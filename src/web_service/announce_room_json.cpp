// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2017 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <future>
#include <string_view>
#include <nlohmann/json.hpp>
#include "common/logging.h"
#include "common/room_mod_manifest.h"
#include "web_service/announce_room_json.h"
#include "web_service/announce_room_json_codec.h"
#include "web_service/web_backend.h"

namespace AnnounceMultiplayerRoom {

static void to_json(nlohmann::json& json, const Member& member) {
    if (!member.username.empty()) {
        json["username"] = member.username;
    }
    json["nickname"] = member.nickname;
    if (!member.avatar_url.empty()) {
        json["avatarUrl"] = member.avatar_url;
    }
    json["gameName"] = member.game.name;
    json["gameId"] = member.game.id;
}

static void from_json(const nlohmann::json& json, Member& member) {
    member.nickname = json.at("nickname").get<std::string>();
    member.game.name = json.at("gameName").get<std::string>();
    member.game.id = json.at("gameId").get<u64>();
    try {
        member.username = json.at("username").get<std::string>();
        member.avatar_url = json.at("avatarUrl").get<std::string>();
    } catch (const nlohmann::detail::out_of_range&) {
        member.username = member.avatar_url = "";
        LOG_DEBUG(Network, "Member \'{}\' isn't authenticated", member.nickname);
    }
}

void to_json(nlohmann::json& json, const Room& room) {
    json["port"] = room.information.port;
    json["name"] = room.information.name;
    if (!room.information.description.empty()) {
        json["description"] = room.information.description;
    }
    json["preferredGameName"] = room.information.preferred_game.name;
    json["preferredGameId"] = room.information.preferred_game.id;
    json["maxPlayers"] = room.information.member_slots;
    json["netVersion"] = room.net_version;
    json["hasPassword"] = room.has_password;
    bool sanitized_truncated = false;
    const auto sanitized_mods =
        Common::RoomModManifest::SanitizeModList(room.information.mod_list, &sanitized_truncated);
    const bool effective_truncated = room.information.mod_list_truncated || sanitized_truncated;
    const bool effective_has_manifest =
        room.information.has_mod_manifest || effective_truncated || !sanitized_mods.empty();
    if (effective_has_manifest) {
        json["mods"] = sanitized_mods;
    }
    if (effective_truncated) {
        json["modsTruncated"] = true;
    }
    if (room.members.size() > 0) {
        nlohmann::json member_json = room.members;
        json["players"] = member_json;
    }
}

void from_json(const nlohmann::json& json, Room& room) {
    room.verify_uid = json.at("externalGuid").get<std::string>();
    room.ip = json.at("address").get<std::string>();
    room.information.name = json.at("name").get<std::string>();
    try {
        room.information.description = json.at("description").get<std::string>();
    } catch (const nlohmann::detail::out_of_range&) {
        room.information.description = "";
        LOG_DEBUG(Network, "Room \'{}\' doesn't contain a description", room.information.name);
    }
    room.information.host_username = json.at("owner").get<std::string>();
    room.information.port = json.at("port").get<u16>();
    room.information.preferred_game.name = json.at("preferredGameName").get<std::string>();
    room.information.preferred_game.id = json.at("preferredGameId").get<u64>();
    room.information.member_slots = json.at("maxPlayers").get<u32>();
    room.net_version = json.at("netVersion").get<u32>();
    room.has_password = json.at("hasPassword").get<bool>();
    try {
        room.members = json.at("players").get<std::vector<Member>>();
    } catch (const nlohmann::detail::out_of_range& e) {
        LOG_DEBUG(Network, "Out of range {}", e.what());
    }
    bool json_truncated = false;
    if (const auto trunc_it = json.find("modsTruncated");
        trunc_it != json.end() && trunc_it->is_boolean()) {
        json_truncated = trunc_it->get<bool>();
    }
    if (const auto mods_it = json.find("mods"); mods_it != json.end() && mods_it->is_array()) {
        std::vector<std::string> raw_mods;
        std::size_t inspected_items = 0;
        for (const auto& item : *mods_it) {
            if (inspected_items >= Common::RoomModManifest::kMaxRawModArrayItems) {
                json_truncated = true;
                break;
            }
            ++inspected_items;
            if (item.is_string()) {
                const auto& str = item.get_ref<const std::string&>();
                const std::string_view bounded{
                    str.data(),
                    std::min(str.size(), Common::RoomModManifest::kMaxRawModInputBytes)};
                raw_mods.emplace_back(bounded);
            }
        }
        bool sanitized_truncated = false;
        room.information.mod_list =
            Common::RoomModManifest::SanitizeModList(raw_mods, &sanitized_truncated);
        room.information.mod_list_truncated = json_truncated || sanitized_truncated;
        room.information.has_mod_manifest = true;
    } else {
        room.information.mod_list.clear();
        room.information.mod_list_truncated = json_truncated;
        room.information.has_mod_manifest = json_truncated;
    }
}

} // namespace AnnounceMultiplayerRoom

namespace WebService {

// Players choose the name of their game, which may not be UTF-8: dump() alone throws then
static std::string Dump(const nlohmann::json& json) {
    return json.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

void RoomJson::SetRoomInformation(const std::string& name, const std::string& description,
                                  const u16 port, const u32 max_player, const u32 net_version,
                                  const bool has_password,
                                  const AnnounceMultiplayerRoom::GameInfo& preferred_game,
                                  const std::vector<std::string>& mod_list,
                                  bool mod_list_truncated, bool has_mod_manifest) {
    room.information.name = name;
    room.information.description = description;
    room.information.port = port;
    room.information.member_slots = max_player;
    room.net_version = net_version;
    room.has_password = has_password;
    room.information.preferred_game = preferred_game;
    bool sanitized_truncated = false;
    room.information.mod_list =
        Common::RoomModManifest::SanitizeModList(mod_list, &sanitized_truncated);
    const bool effective_truncated = mod_list_truncated || sanitized_truncated;
    room.information.mod_list_truncated = effective_truncated;
    room.information.has_mod_manifest =
        has_mod_manifest || effective_truncated || !room.information.mod_list.empty();
}
void RoomJson::AddPlayer(const AnnounceMultiplayerRoom::Member& member) {
    room.members.push_back(member);
}

WebService::WebResult RoomJson::Update() {
    if (room_id.empty()) {
        LOG_ERROR(WebService, "Room must be registered to be updated");
        return WebService::WebResult{WebService::WebResult::Code::LibError,
                                     "Room is not registered", ""};
    }
    nlohmann::json json{{"players", room.members}};
    return client.PostJson(fmt::format("/lobby/{}", room_id), Dump(json), false);
}

WebService::WebResult RoomJson::Register() {
    nlohmann::json json = room;
    auto result = client.PostJson("/lobby", Dump(json), false);
    if (result.result_code != WebService::WebResult::Code::Success) {
        return result;
    }
    try {
        auto reply_json = nlohmann::json::parse(result.returned_data);
        room = reply_json.get<AnnounceMultiplayerRoom::Room>();
        room_id = reply_json.at("id").get<std::string>();
    } catch (const nlohmann::json::exception& e) {
        LOG_ERROR(WebService, "Couldn't parse the lobby register reply: {}", e.what());
        return WebService::WebResult{WebService::WebResult::Code::LibError,
                                     "Couldn't parse the lobby reply", ""};
    }
    return WebService::WebResult{WebService::WebResult::Code::Success, "", room.verify_uid};
}

void RoomJson::ClearPlayers() {
    room.members.clear();
}

AnnounceMultiplayerRoom::RoomList RoomJson::GetRoomList() {
    // The lobby asks from its own thread, also while the room is announced
    auto reply = Client{host, username, token}.GetJson("/lobby", true).returned_data;
    if (reply.empty()) {
        return {};
    }
    return ParseRoomListReply(reply);
}

AnnounceMultiplayerRoom::RoomList ParseRoomListReply(const std::string& reply) {
    try {
        return nlohmann::json::parse(reply).at("rooms").get<AnnounceMultiplayerRoom::RoomList>();
    } catch (const nlohmann::json::exception& e) {
        LOG_ERROR(WebService, "Couldn't parse the room list reply: {}", e.what());
        return {};
    }
}

void RoomJson::Delete() {
    if (room_id.empty()) {
        LOG_ERROR(WebService, "Room must be registered to be deleted");
    } else {
        // The next room can be registered meanwhile: the thread has its own client, and the id is
        // copied. The threads stay in the vector until the destructor joins them.
        detached_tasks.emplace_back([this, id = room_id] {
            Client{host, username, token}.DeleteJson(fmt::format("/lobby/{}", id), "", false);
        });
    }
}

} // namespace WebService

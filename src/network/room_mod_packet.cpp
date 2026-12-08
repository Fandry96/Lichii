// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <string>
#include <vector>

#include "common/room_mod_manifest.h"
#include "network/packet.h"
#include "network/room_mod_packet.h"

namespace Network {

void WriteRoomModManifestTail(Packet& packet, u64 preferred_game_id,
                              std::span<const std::string> mod_list) {
    const auto sanitized = Common::RoomModManifest::SanitizeModList(mod_list);
    if (sanitized.empty()) {
        return;
    }

    packet.Write(Common::RoomModManifest::kPacketMagic);
    packet.Write(preferred_game_id);
    packet.Write(static_cast<u32>(sanitized.size()));
    for (const auto& mod : sanitized) {
        packet.Write(mod);
    }
}

void ReadRoomModManifestTail(Packet& packet, u64& preferred_game_id,
                             std::vector<std::string>& out_mod_list) {
    out_mod_list.clear();
    if (packet.EndOfPacket()) {
        return;
    }

    u32 magic = 0;
    packet.Read(magic);
    if (!packet || magic != Common::RoomModManifest::kPacketMagic) {
        return;
    }

    u64 game_id = 0;
    u32 count = 0;
    packet.Read(game_id);
    packet.Read(count);
    if (!packet || count > Common::RoomModManifest::kMaxRoomMods) {
        return;
    }

    std::vector<std::string> raw;
    raw.reserve(count);
    for (u32 i = 0; i < count; ++i) {
        std::string entry;
        packet.Read(entry);
        if (!packet) {
            return;
        }
        raw.push_back(std::move(entry));
    }

    preferred_game_id = game_id;
    out_mod_list = Common::RoomModManifest::SanitizeModList(raw);
}

} // namespace Network

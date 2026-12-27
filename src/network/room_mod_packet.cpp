// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <string>
#include <vector>

#include "common/room_mod_manifest.h"
#include "network/packet.h"
#include "network/room_mod_packet.h"

namespace Network {

void WriteRoomModManifestTail(Packet& packet, u64 preferred_game_id,
                              std::span<const std::string> mod_list, bool truncated,
                              bool has_mod_manifest) {
    bool sanitized_truncated = false;
    const auto sanitized = Common::RoomModManifest::SanitizeModList(mod_list, &sanitized_truncated);
    const bool is_truncated = truncated || sanitized_truncated;
    if (!has_mod_manifest && sanitized.empty() && !is_truncated) {
        return;
    }

    packet.Write(Common::RoomModManifest::kPacketMagic);
    packet.Write(preferred_game_id);
    packet.Write(static_cast<u32>(sanitized.size()));
    for (const auto& mod : sanitized) {
        packet.Write(mod);
    }
    packet.Write(static_cast<u8>(is_truncated ? 1 : 0));
}

void ReadRoomModManifestTail(Packet& packet, u64& preferred_game_id,
                             std::vector<std::string>& out_mod_list, bool* out_truncated,
                             bool* out_has_mod_manifest) {
    out_mod_list.clear();
    if (out_truncated != nullptr) {
        *out_truncated = false;
    }
    if (out_has_mod_manifest != nullptr) {
        *out_has_mod_manifest = false;
    }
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
        u32 length = 0;
        packet.Read(length);
        if (!packet || length > kMaxWireModStringBytes || length > packet.GetRemainingBytes()) {
            return;
        }
        std::string entry;
        if (length > 0) {
            entry.resize(length);
            packet.Read(entry.data(), length);
            if (!packet) {
                return;
            }
        }
        raw.push_back(std::move(entry));
    }

    bool wire_truncated = false;
    if (!packet.EndOfPacket()) {
        u8 truncated_flag = 0;
        packet.Read(truncated_flag);
        if (packet) {
            wire_truncated = truncated_flag != 0;
        }
    }

    bool sanitized_truncated = false;
    preferred_game_id = game_id;
    out_mod_list = Common::RoomModManifest::SanitizeModList(raw, &sanitized_truncated);
    if (out_truncated != nullptr) {
        *out_truncated = wire_truncated || sanitized_truncated;
    }
    if (out_has_mod_manifest != nullptr) {
        *out_has_mod_manifest = true;
    }
}

} // namespace Network

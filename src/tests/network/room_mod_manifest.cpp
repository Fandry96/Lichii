// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/room_mod_manifest.h"
#include "core/file_sys/registered_cache.h"
#include "core/file_sys/vfs/vfs_vector.h"
#include "network/network.h"
#include "network/packet.h"
#include "network/room.h"
#include "network/room_mod_packet.h"
#include "tests/common/temp_dir.h"

#ifdef ENABLE_WEB_SERVICE
#include <nlohmann/json.hpp>
#include "common/announce_multiplayer_room.h"
#include "web_service/announce_room_json_codec.h"
#endif

namespace {

using namespace Common::RoomModManifest;

void CreateDummyFile(const std::filesystem::path& file) {
    std::filesystem::create_directories(file.parent_path());
    std::ofstream out(file, std::ios::binary);
    out << "payload";
}

} // namespace

TEST_CASE("RoomModManifest sanitizes, deduplicates, truncates, and bounds mod lists",
          "[network][room_mod_manifest]") {
    std::vector<std::string> raw = {
        "  60FPS Mod  ",
        "60fps mod", // case-insensitive duplicate
        "HD\x07\nTextures",
        "   ",
        std::string(63, 'A') + "\xC3\xA9", // 63 ASCII + 2-byte UTF-8 'é' must not split mid-char
        "Alpha Patch",
    };

    const auto cleaned = SanitizeModList(raw);
    REQUIRE(cleaned.size() == 4);
    CHECK(cleaned[0] == "60FPS Mod");
    CHECK(cleaned[1] == std::string(63, 'A'));
    CHECK(cleaned[2] == "Alpha Patch");
    CHECK(cleaned[3] == "HDTextures");

    // Deterministic sorting BEFORE capping at kMaxRoomMods regardless of input order.
    std::vector<std::string> asc;
    std::vector<std::string> desc;
    for (std::size_t i = 0; i < kMaxRoomMods + 10; ++i) {
        const std::string name =
            (i < 10 ? "Mod_0" : "Mod_") + std::to_string(i);
        asc.push_back(name);
    }
    desc.assign(asc.rbegin(), asc.rend());
    bool asc_truncated = false;
    bool desc_truncated = false;
    const auto bounded_asc = SanitizeModList(asc, &asc_truncated);
    const auto bounded_desc = SanitizeModList(desc, &desc_truncated);
    CHECK(bounded_asc.size() == kMaxRoomMods);
    CHECK(bounded_asc == bounded_desc);
    CHECK(bounded_asc.front() == "Mod_00");
    CHECK(asc_truncated);
    CHECK(desc_truncated);

    // Raw mod input strings larger than kMaxRawModInputBytes are clamped before scanning.
    const std::string huge_spaces_with_tail =
        std::string(kMaxRawModInputBytes, ' ') + "HiddenPast1024";
    const std::string huge_prefix_and_tail =
        "ValidPrefix " + std::string(kMaxRawModInputBytes, ' ') + "TailPast1024";
    const auto clamped_raw =
        SanitizeModList(std::vector<std::string>{huge_spaces_with_tail, huge_prefix_and_tail});
    REQUIRE(clamped_raw.size() == 1);
    CHECK(clamped_raw[0] == "ValidPrefix");
}

TEST_CASE("RoomModManifest computes match, missing, and extra compatibility diffs",
          "[network][room_mod_manifest]") {
    SECTION("Empty room mod list reports NoModsAdvertised") {
        const std::vector<std::string> room_mods{};
        const std::vector<std::string> local_mods{"60FPS"};
        const auto diff = CompareMods(room_mods, local_mods);
        CHECK(diff.status == CompatibilityStatus::NoModsAdvertised);
        CHECK(diff.missing.empty());
        CHECK(diff.extra.empty());
    }

    SECTION("Explicitly-shared 0-mod vanilla host flags extra local mods and matches vanilla clients") {
        const std::vector<std::string> vanilla_host{};
        const std::vector<std::string> vanilla_client{};
        const auto vanilla_match = CompareMods(vanilla_host, vanilla_client, false, false, true);
        CHECK(vanilla_match.status == CompatibilityStatus::Compatible);
        CHECK(vanilla_match.matched.empty());
        CHECK(vanilla_match.missing.empty());
        CHECK(vanilla_match.extra.empty());

        const std::vector<std::string> modded_client{"60FPS", "cheat_infinite_hp.txt"};
        const auto vanilla_mismatch = CompareMods(vanilla_host, modded_client, false, false, true);
        CHECK(vanilla_mismatch.status == CompatibilityStatus::Mismatch);
        CHECK(vanilla_mismatch.missing.empty());
        CHECK(vanilla_mismatch.extra ==
              std::vector<std::string>{"60FPS", "cheat_infinite_hp.txt"});
    }

    SECTION("Identical sets (ignoring case and order) report Compatible") {
        const std::vector<std::string> room_mods{"HD Textures", "60FPS"};
        const std::vector<std::string> local_mods{"60fps", "hd textures"};
        const auto diff = CompareMods(room_mods, local_mods);
        CHECK(diff.status == CompatibilityStatus::Compatible);
        CHECK(diff.matched.size() == 2);
        CHECK(diff.missing.empty());
        CHECK(diff.extra.empty());
    }

    SECTION("Missing and extra local mods are reported accurately") {
        const std::vector<std::string> room_mods{"60FPS", "Netplay Fix", "HD Pack"};
        const std::vector<std::string> local_mods{"60FPS", "Custom Music"};
        const auto diff = CompareMods(room_mods, local_mods);
        CHECK(diff.status == CompatibilityStatus::Mismatch);
        CHECK_FALSE(diff.truncated);
        CHECK(diff.matched == std::vector<std::string>{"60FPS"});
        CHECK(diff.missing == std::vector<std::string>{"HD Pack", "Netplay Fix"});
        CHECK(diff.extra == std::vector<std::string>{"Custom Music"});
    }

    SECTION("Truncated manifests never falsely report Compatible or uncertain missing/extra") {
        const std::vector<std::string> identical{"60FPS", "HD Textures"};
        const auto room_trunc = CompareMods(identical, identical, true, false);
        CHECK(room_trunc.status == CompatibilityStatus::Incomplete);
        CHECK(room_trunc.truncated);
        CHECK(room_trunc.matched.size() == 2);

        const auto local_trunc = CompareMods(identical, identical, false, true);
        CHECK(local_trunc.status == CompatibilityStatus::Incomplete);
        CHECK(local_trunc.truncated);

        // Empty room list with room_truncated == true must preserve Incomplete (not NoModsAdvertised).
        const std::vector<std::string> empty_room{};
        const auto empty_trunc = CompareMods(empty_room, identical, true, false);
        CHECK(empty_trunc.status == CompatibilityStatus::Incomplete);
        CHECK(empty_trunc.truncated);

        // When room is truncated, a confirmed missing mod still yields Mismatch, while an extra
        // local mod is uncertain (could exist past room's 32-mod wire cap) and is NOT falsely flagged.
        const std::vector<std::string> room_a{"60FPS", "A"};
        const std::vector<std::string> local_b{"60FPS", "B"};
        const auto trunc_mismatch = CompareMods(room_a, local_b, true, false);
        CHECK(trunc_mismatch.status == CompatibilityStatus::Mismatch);
        CHECK(trunc_mismatch.truncated);
        CHECK(trunc_mismatch.missing == std::vector<std::string>{"A"});
        CHECK(trunc_mismatch.extra.empty());

        // When client has >32 local mods (unbounded) including ZShared, ZShared is NOT falsely missing.
        std::vector<std::string> many_local;
        for (std::size_t i = 0; i < kMaxRoomMods; ++i) {
            many_local.push_back((i < 10 ? "Mod0" : "Mod") + std::to_string(i));
        }
        many_local.push_back("ZShared");
        const std::vector<std::string> room_z{"ZShared"};
        const auto diff_unbounded = CompareMods(room_z, many_local, false, false);
        CHECK(diff_unbounded.matched == std::vector<std::string>{"ZShared"});
        CHECK(diff_unbounded.missing.empty());
        CHECK(diff_unbounded.extra.size() == kMaxRoomMods);
    }
}

TEST_CASE("RoomModManifest collects active non-disabled game mods from LoadDir",
          "[network][room_mod_manifest]") {
    Tests::TempDir tmp{"lichii_room_mod_test"};
    constexpr u64 title_id = 0x01007EF00011E000ULL;
    const auto game_dir = tmp.Path() / "01007EF00011E000";

    CreateDummyFile(game_dir / "60FPS" / "exefs" / "1.0.pchtxt");
    CreateDummyFile(game_dir / "HD Pack" / "romfs" / "tex.bin");
    CreateDummyFile(game_dir / "Lite Pack" / "romfslite" / "lite.bin");
    CreateDummyFile(game_dir / "Ext Pack" / "romfs_ext" / "ext.bin");
    CreateDummyFile(game_dir / "cheat_quick.txt");
    CreateDummyFile(game_dir / "[Host redirect] Nextendo" / "romfs" / "cfg.bin");
    CreateDummyFile(game_dir / "Disabled Mod" / "cheats" / "ABCDEF0123456789.txt");
    // Empty folder with no romfs/exefs/cheats payload should be ignored.
    std::filesystem::create_directories(game_dir / "Empty Folder");

    const std::vector<std::string> disabled{"Disabled Mod"};
    const auto active_with_redirect = CollectActiveGameMods(tmp.Path(), title_id, disabled, true);
    CHECK(active_with_redirect == std::vector<std::string>{"60FPS", "[Host redirect] Nextendo",
                                                           "cheat_quick.txt", "Ext Pack",
                                                           "HD Pack", "Lite Pack"});

    const auto active_without_redirect =
        CollectActiveGameMods(tmp.Path(), title_id, disabled, false);
    CHECK(active_without_redirect == std::vector<std::string>{"60FPS", "cheat_quick.txt",
                                                              "Ext Pack", "HD Pack", "Lite Pack"});

    // Inherited parent-title mods (multi-program titles) are merged and overflow sets out_truncated.
    constexpr u64 parent_id = 0x01007EF00011D000ULL;
    const auto parent_dir = tmp.Path() / "01007EF00011D000";
    CreateDummyFile(parent_dir / "Parent Shared Mod" / "romfs" / "shared.bin");
    CreateDummyFile(parent_dir / "60FPS" / "exefs" / "dup.pchtxt");
    bool truncated = false;
    const auto with_parent =
        CollectActiveGameMods(tmp.Path(), title_id, disabled, false, parent_id, &truncated);
    CHECK_FALSE(truncated);
    CHECK(with_parent == std::vector<std::string>{"60FPS", "cheat_quick.txt", "Ext Pack",
                                                  "HD Pack", "Lite Pack", "Parent Shared Mod"});

    // Active SDMC LayeredFS / manual_html mod is detected unless "SDMC" is disabled.
    const auto sdmc_dir = tmp.Path() / "sdmc_contents";
    CreateDummyFile(sdmc_dir / "01007EF00011E000" / "manual_html" / "index.html");
    const auto with_sdmc = CollectActiveGameMods(tmp.Path(), title_id, disabled, false, parent_id,
                                                 &truncated, sdmc_dir, true);
    CHECK(std::ranges::find(with_sdmc, "SDMC") != with_sdmc.end());
    const std::vector<std::string> disabled_sdmc{"Disabled Mod", "SDMC"};
    const auto without_sdmc = CollectActiveGameMods(tmp.Path(), title_id, disabled_sdmc, false,
                                                    parent_id, &truncated, sdmc_dir, true);
    CHECK(std::ranges::find(without_sdmc, "SDMC") == without_sdmc.end());
    const auto sdmc_diff = CompareMods(with_sdmc, without_sdmc);
    CHECK(sdmc_diff.status == CompatibilityStatus::Mismatch);
    CHECK(sdmc_diff.missing == std::vector<std::string>{"SDMC"});

    // LoadDir manual_html payload is also recognized.
    CreateDummyFile(game_dir / "Manual Patch" / "manual_html" / "page.html");
    const auto with_manual =
        CollectActiveGameMods(tmp.Path(), title_id, disabled, false, parent_id, &truncated);
    CHECK(std::ranges::find(with_manual, "Manual Patch") != with_manual.end());

    // Overflow (> kMaxRoomMods) sets out_truncated so callers never falsely claim full match.
    for (std::size_t i = 0; i < kMaxRoomMods; ++i) {
        CreateDummyFile(game_dir / ("Overflow_" + std::to_string(i)) / "romfs" / "f.bin");
    }
    const auto overflowed =
        CollectActiveGameMods(tmp.Path(), title_id, disabled, false, parent_id, &truncated);
    CHECK(overflowed.size() == kMaxRoomMods);
    CHECK(truncated);
}

TEST_CASE("RoomModPacket preserves backward compatibility for legacy and modern packets",
          "[network][room_mod_manifest]") {
    SECTION("Legacy packet with no trailing bytes yields empty mod list") {
        Network::Packet packet;
        packet.Write(std::string{"Legacy Room"});
        packet.Write(static_cast<u32>(0));

        std::string room_name;
        u32 members = 1;
        packet.Read(room_name);
        packet.Read(members);
        CHECK(room_name == "Legacy Room");
        CHECK(members == 0);

        u64 game_id = 0x1234ULL;
        std::vector<std::string> mods{"stale"};
        bool has_manifest = true;
        Network::ReadRoomModManifestTail(packet, game_id, mods, nullptr, &has_manifest);
        CHECK(game_id == 0x1234ULL);
        CHECK(mods.empty());
        CHECK_FALSE(has_manifest);
    }

    SECTION("Unadvertised empty mod list writes zero trailing bytes while 0-mod vanilla host round-trips") {
        Network::Packet packet;
        packet.Write(static_cast<u32>(42));
        const std::size_t before = packet.GetDataSize();
        const std::vector<std::string> empty{};
        Network::WriteRoomModManifestTail(packet, 0x01007EF00011E000ULL, empty, false, false);
        CHECK(packet.GetDataSize() == before);

        Network::Packet vanilla_packet;
        Network::WriteRoomModManifestTail(vanilla_packet, 0x01007EF00011E000ULL, empty, false,
                                          true);
        CHECK(vanilla_packet.GetDataSize() > 0);
        u64 game_id = 0;
        std::vector<std::string> decoded{"stale"};
        bool truncated = true;
        bool has_manifest = false;
        Network::ReadRoomModManifestTail(vanilla_packet, game_id, decoded, &truncated,
                                         &has_manifest);
        CHECK(game_id == 0x01007EF00011E000ULL);
        CHECK(decoded.empty());
        CHECK_FALSE(truncated);
        CHECK(has_manifest);
    }

    SECTION("Modern packet round-trips preferred game ID and sanitized mod list") {
        Network::Packet packet;
        packet.Write(std::string{"Modded Room"});
        const std::vector<std::string> input{"Netplay Fix", "60FPS", "60fps"};
        Network::WriteRoomModManifestTail(packet, 0x01007EF00011E000ULL, input);

        std::string room_name;
        packet.Read(room_name);
        CHECK(room_name == "Modded Room");

        u64 game_id = 0;
        std::vector<std::string> decoded;
        bool truncated = true;
        Network::ReadRoomModManifestTail(packet, game_id, decoded, &truncated);
        CHECK(game_id == 0x01007EF00011E000ULL);
        CHECK(decoded == std::vector<std::string>{"60FPS", "Netplay Fix"});
        CHECK_FALSE(truncated);
    }

    SECTION("Truncated flag round-trips cleanly and defaults to false for older trailers") {
        Network::Packet packet;
        const std::vector<std::string> input{"60FPS"};
        Network::WriteRoomModManifestTail(packet, 0x01007EF00011E000ULL, input, true);

        u64 game_id = 0;
        std::vector<std::string> decoded;
        bool truncated = false;
        Network::ReadRoomModManifestTail(packet, game_id, decoded, &truncated);
        CHECK(game_id == 0x01007EF00011E000ULL);
        CHECK(decoded == std::vector<std::string>{"60FPS"});
        CHECK(truncated);

        // Older peer trailer without trailing truncation byte decodes with truncated == false.
        Network::Packet legacy_tail;
        legacy_tail.Write(kPacketMagic);
        legacy_tail.Write(static_cast<u64>(0x01007EF00011E000ULL));
        legacy_tail.Write(static_cast<u32>(1));
        legacy_tail.Write(std::string{"60FPS"});
        truncated = true;
        Network::ReadRoomModManifestTail(legacy_tail, game_id, decoded, &truncated);
        CHECK(decoded == std::vector<std::string>{"60FPS"});
        CHECK_FALSE(truncated);
    }

    SECTION("Oversized mod count in malformed packet is rejected safely") {
        Network::Packet packet;
        packet.Write(kPacketMagic);
        packet.Write(static_cast<u64>(0x01007EF00011E000ULL));
        packet.Write(static_cast<u32>(kMaxRoomMods + 100));

        u64 game_id = 99;
        std::vector<std::string> decoded;
        Network::ReadRoomModManifestTail(packet, game_id, decoded);
        CHECK(game_id == 99);
        CHECK(decoded.empty());
    }

    SECTION("Oversized wire string length above kMaxWireModStringBytes is rejected") {
        Network::Packet packet;
        packet.Write(kPacketMagic);
        packet.Write(static_cast<u64>(0x01007EF00011E000ULL));
        packet.Write(static_cast<u32>(1));
        packet.Write(std::string(Network::kMaxWireModStringBytes + 1, 'A'));

        u64 game_id = 77;
        std::vector<std::string> decoded{"stale"};
        bool truncated = true;
        Network::ReadRoomModManifestTail(packet, game_id, decoded, &truncated);
        CHECK(game_id == 77);
        CHECK(decoded.empty());
        CHECK_FALSE(truncated);
    }

    SECTION("Wire string length exceeding remaining unread bytes is rejected") {
        Network::Packet packet;
        packet.Write(kPacketMagic);
        packet.Write(static_cast<u64>(0x01007EF00011E000ULL));
        packet.Write(static_cast<u32>(1));
        packet.Write(static_cast<u32>(128));
        packet.Write(static_cast<u32>(0x12345678U));

        u64 game_id = 88;
        std::vector<std::string> decoded{"stale"};
        bool truncated = true;
        Network::ReadRoomModManifestTail(packet, game_id, decoded, &truncated);
        CHECK(game_id == 88);
        CHECK(decoded.empty());
        CHECK_FALSE(truncated);
    }
}

#ifdef ENABLE_WEB_SERVICE
TEST_CASE("announce_room_json serializes and deserializes room mod manifests",
          "[network][room_mod_manifest]") {
    SECTION("to_json sanitizes, sorts, deduplicates, and sets modsTruncated") {
        AnnounceMultiplayerRoom::Room room;
        room.information.name = "Test Room";
        room.information.port = 24872;
        room.information.member_slots = 4;
        room.information.preferred_game = {.name = "Game", .id = 0x01007EF00011E000ULL};
        room.information.mod_list = {"Netplay Fix", " 60FPS ", "60fps"};
        room.information.mod_list_truncated = true;

        const nlohmann::json serialized = room;
        REQUIRE(serialized.contains("mods"));
        CHECK(serialized.at("mods").get<std::vector<std::string>>() ==
              std::vector<std::string>{"60FPS", "Netplay Fix"});
        CHECK(serialized.value("modsTruncated", false));

        AnnounceMultiplayerRoom::Room empty_room;
        empty_room.information.name = "Unadvertised Room";
        const nlohmann::json empty_json = empty_room;
        CHECK_FALSE(empty_json.contains("mods"));
        CHECK_FALSE(empty_json.contains("modsTruncated"));

        // Explicitly-shared 0-mod vanilla host emits `"mods": []`.
        AnnounceMultiplayerRoom::Room vanilla_room;
        vanilla_room.information.name = "Vanilla Room";
        vanilla_room.information.has_mod_manifest = true;
        const nlohmann::json vanilla_json = vanilla_room;
        REQUIRE(vanilla_json.contains("mods"));
        CHECK(vanilla_json.at("mods").is_array());
        CHECK(vanilla_json.at("mods").empty());
        CHECK_FALSE(vanilla_json.contains("modsTruncated"));
    }

    SECTION("from_json round-trips mods, handles legacy payloads, and bounds raw arrays") {
        const nlohmann::json base{
            {"externalGuid", "guid-1"},
            {"address", "127.0.0.1"},
            {"name", "Modded Lobby"},
            {"owner", "Host"},
            {"port", 24872},
            {"preferredGameName", "Game"},
            {"preferredGameId", 0x01007EF00011E000ULL},
            {"maxPlayers", 8},
            {"netVersion", 1},
            {"hasPassword", false},
        };

        // Legacy payload without mods/modsTruncated.
        const auto legacy = base.get<AnnounceMultiplayerRoom::Room>();
        CHECK(legacy.information.mod_list.empty());
        CHECK_FALSE(legacy.information.mod_list_truncated);
        CHECK_FALSE(legacy.information.has_mod_manifest);

        // Explicitly-shared 0-mod vanilla payload with `"mods": []`.
        nlohmann::json vanilla_payload = base;
        vanilla_payload["mods"] = nlohmann::json::array();
        const auto vanilla = vanilla_payload.get<AnnounceMultiplayerRoom::Room>();
        CHECK(vanilla.information.mod_list.empty());
        CHECK_FALSE(vanilla.information.mod_list_truncated);
        CHECK(vanilla.information.has_mod_manifest);

        // Modern payload ignores non-strings and sanitizes.
        nlohmann::json modern_json = base;
        modern_json["mods"] = nlohmann::json::array({"  HD Pack  ", 42, "60FPS", "60fps"});
        modern_json["modsTruncated"] = false;
        const auto modern = modern_json.get<AnnounceMultiplayerRoom::Room>();
        CHECK(modern.information.mod_list == std::vector<std::string>{"60FPS", "HD Pack"});
        CHECK_FALSE(modern.information.mod_list_truncated);
        CHECK(modern.information.has_mod_manifest);

        // Oversized raw mods array (> kMaxRawModArrayItems) stops early and marks truncated.
        nlohmann::json oversized_json = base;
        nlohmann::json arr = nlohmann::json::array();
        for (std::size_t i = 0; i < kMaxRawModArrayItems + 10; ++i) {
            arr.push_back("Mod_" + std::to_string(i));
        }
        oversized_json["mods"] = arr;
        const auto oversized = oversized_json.get<AnnounceMultiplayerRoom::Room>();
        CHECK(oversized.information.mod_list.size() == kMaxRoomMods);
        CHECK(oversized.information.mod_list_truncated);
        CHECK(oversized.information.has_mod_manifest);

        // Oversized array of non-string items (> kMaxRawModArrayItems) also stops at 256 items.
        nlohmann::json non_string_flood = base;
        nlohmann::json int_arr = nlohmann::json::array();
        for (std::size_t i = 0; i < kMaxRawModArrayItems + 50; ++i) {
            int_arr.push_back(static_cast<int>(i));
        }
        int_arr.push_back("UnreachableTailMod");
        non_string_flood["mods"] = int_arr;
        const auto flooded = non_string_flood.get<AnnounceMultiplayerRoom::Room>();
        CHECK(flooded.information.mod_list.empty());
        CHECK(flooded.information.mod_list_truncated);
        CHECK(flooded.information.has_mod_manifest);

        // Oversized JSON string (> kMaxRawModInputBytes) is clamped before string copy/UTF-8 scan.
        nlohmann::json huge_str_json = base;
        huge_str_json["mods"] = nlohmann::json::array(
            {std::string(kMaxRawModInputBytes, ' ') + "DroppedPast1024",
             "PrefixMod " + std::string(kMaxRawModInputBytes, ' ') + "DroppedTail"});
        const auto huge_str_room = huge_str_json.get<AnnounceMultiplayerRoom::Room>();
        CHECK(huge_str_room.information.mod_list == std::vector<std::string>{"PrefixMod"});
    }
}
#endif

TEST_CASE("Room::GetRoomInformation is thread-safe concurrently with Room::Create and Room::Destroy",
          "[network][room_mod_manifest]") {
    REQUIRE(Network::Init());
    struct NetworkGuard {
        ~NetworkGuard() {
            Network::Shutdown();
        }
    } guard;

    Network::Room room;
    std::atomic<bool> reader_started{false};
    std::atomic<bool> stop{false};
    std::atomic<std::size_t> snapshots_read{0};
    std::atomic<bool> saw_invalid_snapshot{false};

    std::thread reader([&] {
        reader_started.store(true, std::memory_order_release);
        while (!stop.load(std::memory_order_relaxed)) {
            const auto info = room.GetRoomInformation();
            const bool has_pwd = room.HasPassword();
            (void)has_pwd;
            if (!info.name.empty()) {
                if (info.name != "Concurrent Test Room" || info.member_slots != 8 ||
                    !info.has_mod_manifest) {
                    saw_invalid_snapshot.store(true, std::memory_order_relaxed);
                }
            } else if (info.member_slots != 0 || !info.mod_list.empty() || info.has_mod_manifest) {
                saw_invalid_snapshot.store(true, std::memory_order_relaxed);
            }
            snapshots_read.fetch_add(1, std::memory_order_relaxed);
        }
    });

    while (!reader_started.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    const AnnounceMultiplayerRoom::GameInfo game{.name = "Test Title",
                                                 .id = 0x01007EF00011E000ULL};
    const std::vector<std::string> mods{"60FPS", "HD Pack"};
    for (int iter = 0; iter < 25; ++iter) {
        const bool created =
            room.Create("Concurrent Test Room", "Stress test", "127.0.0.1", 0, "secret", 8,
                        "HostUser", game, nullptr, {}, mods, false, true);
        REQUIRE(created);
        room.Destroy();
    }

    stop.store(true, std::memory_order_relaxed);
    reader.join();

    CHECK(snapshots_read.load() > 0);
    CHECK_FALSE(saw_invalid_snapshot.load());
    const auto final_info = room.GetRoomInformation();
    CHECK(final_info.name.empty());
    CHECK(final_info.member_slots == 0);
    CHECK(final_info.mod_list.empty());
    CHECK_FALSE(final_info.has_mod_manifest);
}

TEST_CASE("ContentProviderUnion and ManualContentProvider synchronize concurrent readers and writers",
          "[network][room_mod_manifest]") {
    constexpr u64 base_app_id = 0x01007EF00011E000ULL;
    constexpr u64 child_program_id = base_app_id + 1;
    const auto dummy_file =
        std::make_shared<FileSys::VectorVfsFile>(std::vector<u8>{0x1, 0x2, 0x3, 0x4}, "dummy.nca");

    FileSys::ContentProviderUnion union_provider;
    FileSys::ManualContentProvider manual_provider;
    union_provider.SetSlot(FileSys::ContentProviderUnionSlot::FrontendManual, &manual_provider);

    std::atomic<bool> reader_started{false};
    std::atomic<bool> stop{false};
    std::atomic<std::size_t> reader_queries{0};
    std::atomic<bool> saw_unexpected_parent{false};

    std::thread reader([&] {
        reader_started.store(true, std::memory_order_release);
        while (!stop.load(std::memory_order_relaxed)) {
            const auto parent = union_provider.GetParentApplicationId(child_program_id);
            if (parent.has_value() && *parent != base_app_id) {
                saw_unexpected_parent.store(true, std::memory_order_relaxed);
            }
            const auto entries = union_provider.ListEntriesFilter(
                FileSys::TitleType::Application, FileSys::ContentRecordType::Meta, base_app_id);
            (void)entries;
            const auto path = manual_provider.GetApplicationPath(base_app_id);
            (void)path;
            reader_queries.fetch_add(1, std::memory_order_relaxed);
        }
    });

    while (!reader_started.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    for (int iter = 0; iter < 500; ++iter) {
        manual_provider.AddEntry(FileSys::TitleType::Application, FileSys::ContentRecordType::Meta,
                                 base_app_id, dummy_file);
        manual_provider.AddEntry(FileSys::TitleType::Application,
                                 FileSys::ContentRecordType::Program, child_program_id, dummy_file);
        manual_provider.AddEntryWithVersion(
            FileSys::TitleType::Update, FileSys::ContentRecordType::Program,
            FileSys::GetUpdateTitleID(base_app_id), static_cast<u32>(iter + 1), "1.0", dummy_file);
        manual_provider.ReplaceApplicationPaths({{base_app_id, "game.nsp"}});
        if ((iter % 10) == 0) {
            union_provider.SetSlot(FileSys::ContentProviderUnionSlot::FrontendManual, nullptr);
            union_provider.SetSlot(FileSys::ContentProviderUnionSlot::FrontendManual,
                                   &manual_provider);
        }
        manual_provider.ClearAllEntries();
    }

    stop.store(true, std::memory_order_relaxed);
    reader.join();

    manual_provider.AddEntry(FileSys::TitleType::Application, FileSys::ContentRecordType::Meta,
                             base_app_id, dummy_file);
    manual_provider.AddEntry(FileSys::TitleType::Application, FileSys::ContentRecordType::Program,
                             child_program_id, dummy_file);
    CHECK(union_provider.GetParentApplicationId(child_program_id) ==
          std::optional<u64>{base_app_id});
    CHECK(reader_queries.load() > 0);
    CHECK_FALSE(saw_unexpected_parent.load());
}

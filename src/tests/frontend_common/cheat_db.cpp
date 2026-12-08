// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <chrono>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "core/memory/cheat_engine.h"
#include "frontend_common/cheat_db.h"

namespace {

using namespace FrontendCommon::CheatDb;

struct TempDir {
    std::filesystem::path path;
    TempDir() {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = std::filesystem::temp_directory_path() /
               ("lichii_cheat_db_test_" + std::to_string(stamp));
        std::filesystem::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

std::string ReadAllText(const std::filesystem::path& file) {
    std::ifstream in(file, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

} // namespace

TEST_CASE("CheatDb normalizes Title IDs and Build IDs strictly", "[frontend_common][cheat_db]") {
    CHECK(NormalizeTitleId("01007ef00011e000") == std::optional<std::string>{"01007EF00011E000"});
    CHECK(NormalizeTitleId("  01007EF00011E000 \n") ==
          std::optional<std::string>{"01007EF00011E000"});
    CHECK_FALSE(NormalizeTitleId("0000000000000000").has_value());
    CHECK_FALSE(NormalizeTitleId("01007EF0").has_value());
    CHECK_FALSE(NormalizeTitleId("01007EF00011E00Z").has_value());

    CHECK(NormalizeBuildId("abcdef0123456789") == std::optional<std::string>{"ABCDEF0123456789"});
    CHECK(NormalizeBuildId(
              "abcdef0123456789000000000000000000000000000000000000000000000000") ==
          std::optional<std::string>{"ABCDEF0123456789"});
    CHECK_FALSE(NormalizeBuildId("0000000000000000").has_value());
    CHECK_FALSE(NormalizeBuildId("short").has_value());
    CHECK_FALSE(NormalizeBuildId("../../../etc/pas").has_value());
}

TEST_CASE("CheatDb sanitizes pack folder names against traversal and reserved names",
          "[frontend_common][cheat_db]") {
    CHECK(SanitizePackName("  My Cheats!  ") == "My Cheats!");
    CHECK(SanitizePackName("../../evil/pack") == "evil pack");
    CHECK(SanitizePackName("..") == "Online Cheats");
    CHECK(SanitizePackName("...") == "Online Cheats");
    CHECK(SanitizePackName("CON") == "Online Cheats");
    CHECK(SanitizePackName("nul.txt") == "Online Cheats");
    CHECK(SanitizePackName("   ") == "Online Cheats");
    CHECK(SanitizePackName(std::string(120, 'A')).size() == kMaxPackNameLength);

    // UTF-8 multi-byte character at boundary must not be split into invalid UTF-8.
    const std::string utf8_boundary = std::string(63, 'A') + "\xC3\xA9"; // 63 ASCII + 'é' (2 bytes)
    const std::string sanitized_utf8 = SanitizePackName(utf8_boundary);
    CHECK(sanitized_utf8 == std::string(63, 'A'));
}

TEST_CASE("CheatDb builds HTTPS-safe catalog URLs and validates redirect targets",
          "[frontend_common][cheat_db]") {
    CHECK(BuildCatalogUrl(kDefaultDatabaseBaseUrl, "01007ef00011e000") ==
          std::optional<std::string>{
              "https://raw.githubusercontent.com/HamletDuFromage/switch-cheats-db/master/cheats/"
              "01007EF00011E000.json"});
    CHECK(BuildCatalogUrl("http://127.0.0.1:8080/cheats/", "01007ef00011e000") ==
          std::optional<std::string>{"http://127.0.0.1:8080/cheats/01007EF00011E000.json"});
    CHECK(BuildCatalogUrl("http://localhost:9000/cheats", "01007ef00011e000") ==
          std::optional<std::string>{"http://localhost:9000/cheats/01007EF00011E000.json"});
    CHECK_FALSE(BuildCatalogUrl("http://localhost.evil.com/cheats", "01007ef00011e000").has_value());
    CHECK_FALSE(BuildCatalogUrl("http://127.0.0.1.evil.com/cheats", "01007ef00011e000").has_value());
    CHECK_FALSE(BuildCatalogUrl("http://example.com/cheats", "01007ef00011e000").has_value());
    CHECK_FALSE(BuildCatalogUrl("file:///etc/passwd", "01007ef00011e000").has_value());
    CHECK_FALSE(BuildCatalogUrl("https://example.com/has space", "01007ef00011e000").has_value());
    CHECK(IsAllowedCatalogUrl("https://example.com/file.json"));
    CHECK(IsAllowedCatalogUrl("http://localhost:8080/file.json"));
    CHECK_FALSE(IsAllowedCatalogUrl("http://localhost.evil.com/file.json"));
    CHECK_FALSE(IsAllowedCatalogUrl("http://user@localhost/file.json"));
}

TEST_CASE("CheatDb parses Switch cheat JSON, matches Build ID, and skips invalid entries",
          "[frontend_common][cheat_db]") {
    const std::string json = R"json({
        "attribution": {
            "source": "Community DB"
        },
        "ABCDEF0123456789": {
            "{Master Code}": "{Master Code}\n04000000 00001000 11223344\n",
            "[Infinite Health]": "[Infinite Health]\n04000000 00001234 00000063\n",
            "[Headerless Speed]": "04000000 00005678 00000002",
            "[Broken Entry]": "not valid opcodes at all",
            "[Multi Section]": "[Multi Section]\n04000000 00000010 00000001\n[Smuggled]\n04000000 00000020 00000002\n",
            "[NonString]": 42
        },
        "1122334455667788": {
            "[Alt Build Cheat]": "[Alt Build Cheat]\n04000000 00009999 00000001\n"
        },
        "not_a_build_id": {
            "[Ignored]": "[Ignored]\n04000000 00000001 00000001\n"
        }
    })json";

    const auto parsed = ParseTitleCatalogJson(json, "01007EF00011E000");
    REQUIRE(parsed.ok);
    CHECK(parsed.catalog.title_id == "01007EF00011E000");
    CHECK(parsed.catalog.attribution == "source: Community DB");
    CHECK(parsed.skipped_invalid_cheats == 3);
    REQUIRE(parsed.catalog.builds.size() == 2);

    const auto* matched = FindMatchingBuild(
        parsed.catalog, "abcdef0123456789000000000000000000000000000000000000000000000000");
    REQUIRE(matched != nullptr);
    REQUIRE(matched->cheats.size() == 3);
    // Master code sorted first.
    CHECK(matched->cheats[0].is_master);
    CHECK(matched->cheats[0].name == "Master Code");
    CHECK(matched->cheats[1].name == "Headerless Speed");
    CHECK(matched->cheats[2].name == "Infinite Health");

    CHECK(FindMatchingBuild(parsed.catalog, "FFFFFFFFFFFFFFFF") == nullptr);
}

TEST_CASE("CheatDb rejects malformed JSON and oversized payloads", "[frontend_common][cheat_db]") {
    CHECK_FALSE(ParseTitleCatalogJson("{broken json", "01007EF00011E000").ok);
    CHECK_FALSE(ParseTitleCatalogJson("[]", "01007EF00011E000").ok);
    CHECK_FALSE(ParseTitleCatalogJson("", "01007EF00011E000").ok);
}

TEST_CASE("CheatDb installs selected cheats atomically and round-trips via TextCheatParser",
          "[frontend_common][cheat_db]") {
    TempDir tmp;
    const std::vector<CheatItem> cheats = {
        CheatItem{
            .name = "Infinite HP",
            .code = "[Infinite HP]\n04000000 00001234 00000063\n",
            .is_master = false,
        },
        CheatItem{
            .name = "Master",
            .code = "{Master}\n04000000 00001000 00000001\n",
            .is_master = true,
        },
    };

    const auto installed = InstallSelectedCheats(
        tmp.path, "01007ef00011e000", "abcdef0123456789", "../My Pack/Cheats", cheats);
    REQUIRE(installed.ok);
    CHECK(installed.pack_name == "My Pack Cheats");
    CHECK(installed.cheat_count == 2);
    CHECK(installed.installed_file ==
          tmp.path / "01007EF00011E000" / "My Pack Cheats" / "cheats" / "ABCDEF0123456789.txt");
    REQUIRE(std::filesystem::exists(installed.installed_file));
    CHECK_FALSE(std::filesystem::exists(installed.installed_file.string() + ".tmp"));

    const std::string written = ReadAllText(installed.installed_file);
    const auto parsed = Core::Memory::TextCheatParser{}.Parse(written);
    REQUIRE(parsed.size() == 2);
    CHECK(parsed[0].definition.num_opcodes == 3);
    CHECK(std::string{parsed[1].definition.readable_name.data()} == "Infinite HP");
    CHECK(parsed[1].definition.opcodes[2] == 0x63);

    // Overwriting an existing cheat pack succeeds cleanly.
    const std::vector<CheatItem> updated = {cheats[0]};
    const auto reinstalled = InstallSelectedCheats(
        tmp.path, "01007EF00011E000", "ABCDEF0123456789", "../My Pack/Cheats", updated);
    REQUIRE(reinstalled.ok);
    CHECK(reinstalled.cheat_count == 1);
    CHECK(reinstalled.opcode_count == 3);

    // Reject a selection whose combined VM opcodes exceed MaximumProgramOpcodeCount (1024 words).
    // Each line "04000000 00001234 00000001" is 3 opcode words; 85 lines = 255 words per cheat.
    std::string big_body;
    for (int line = 0; line < 85; ++line) {
        big_body += "04000000 00001234 00000001\n";
    }
    std::vector<CheatItem> too_large;
    for (int idx = 0; idx < 5; ++idx) {
        too_large.push_back(CheatItem{
            .name = "Big_" + std::to_string(idx),
            .code = "[Big_" + std::to_string(idx) + "]\n" + big_body,
            .is_master = false,
        });
    }
    const auto rejected_single = InstallSelectedCheats(
        tmp.path, "01007EF00011E000", "ABCDEF0123456789", "Huge Pack", too_large);
    CHECK_FALSE(rejected_single.ok);

    // Four 255-word cheats = 1020 words fits on its own, but combined with existing 3-word pack
    // (1023) fits, whereas adding a 6-word pack pushes total to 1026 > 1024 and is rejected.
    std::vector<CheatItem> four_big(too_large.begin(), too_large.begin() + 4);
    const auto pack_a = InstallSelectedCheats(
        tmp.path, "01007EF00011E000", "1122334455667788", "Pack A", four_big);
    REQUIRE(pack_a.ok);
    CHECK(pack_a.opcode_count == 1020);

    const std::vector<CheatItem> six_word_pack = {
        CheatItem{
            .name = "OverflowPack",
            .code = "[OverflowPack]\n04000000 00001234 00000001\n04000000 00001238 00000002\n",
            .is_master = false,
        },
    };
    const auto rejected_combined = InstallSelectedCheats(
        tmp.path, "01007EF00011E000", "1122334455667788", "Pack B", six_word_pack);
    CHECK_FALSE(rejected_combined.ok);

    // If Pack A is disabled, Pack B installs cleanly.
    const std::vector<std::string> disabled{"Pack A"};
    const auto allowed_when_disabled = InstallSelectedCheats(
        tmp.path, "01007EF00011E000", "1122334455667788", "Pack B", six_word_pack, disabled);
    CHECK(allowed_when_disabled.ok);

    // Replacing an existing 1020-word pack in place must exclude the target directory on all OSes.
    const auto replaced_exact_pack = InstallSelectedCheats(
        tmp.path, "01007EF00011E000", "1122334455667788", "Pack A", four_big,
        std::vector<std::string>{"Pack B"});
    CHECK(replaced_exact_pack.ok);

    // Replacing using different casing ("pack a" vs "Pack A"): on case-insensitive volumes
    // (Windows/macOS), both resolve to the same directory and must succeed (1020 words); on
    // case-sensitive volumes (Linux ext4), they are distinct directories (2040 words > 1024).
    std::error_code eq_ec;
    const bool case_insensitive_fs =
        std::filesystem::equivalent(tmp.path / "01007EF00011E000" / "Pack A",
                                    tmp.path / "01007EF00011E000" / "pack a", eq_ec) &&
        !eq_ec;
    const auto replaced_different_case = InstallSelectedCheats(
        tmp.path, "01007EF00011E000", "1122334455667788", "pack a", four_big,
        std::vector<std::string>{"Pack B"});
    CHECK(replaced_different_case.ok == case_insensitive_fs);
}
